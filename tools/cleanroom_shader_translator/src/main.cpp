#include "cli_support.h"
#include "ssa_wave32_ir.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <iostream>
#include <process.h>
#include <random>
#include <stdexcept>

namespace scarlett {
namespace {
uint32_t Number(std::wstring_view input) {
    if (input.empty() || input.front() < L'0' || input.front() > L'9') {
        throw std::runtime_error("Expected an unsigned integer");
    }
    size_t end = 0;
    const auto value = std::stoull(std::wstring(input), &end, input.starts_with(L"0x") ? 16 : 10);
    if (end != input.size() || value > UINT32_MAX) {
        throw std::runtime_error("Expected a 32-bit unsigned integer");
    }
    return static_cast<uint32_t>(value);
}

std::vector<std::wstring_view> Split(std::wstring_view value, wchar_t separator) {
    std::vector<std::wstring_view> fields;
    size_t pos = 0;
    for (;;) {
        const auto end = value.find(separator, pos);
        fields.push_back(value.substr(pos, end == std::wstring_view::npos ? end : end - pos));
        if (end == std::wstring_view::npos) {
            return fields;
        }
        pos = end + 1;
    }
}

struct Range { uint32_t tag, offset, size; };

Range ReadRange(std::wstring_view value) {
    const auto fields = Split(value, L':');
    if (fields.size() != 3 || fields[0].size() != 4 ||
        !std::ranges::all_of(fields[0], [](wchar_t c) { return c >= 32 && c <= 126; })) {
        throw std::runtime_error("Expected --native FOURCC:OFFSET:SIZE");
    }
    std::string tag;
    for (const wchar_t c : fields[0]) {
        tag.push_back(static_cast<char>(c));
    }
    return {Tag(tag), Number(fields[1]), Number(fields[2])};
}

uint8_t ByteValue(std::wstring_view arg) {
    const uint32_t value = Number(arg);
    if (value > UINT8_MAX) {
        throw std::runtime_error("Expected an integer in 0..255");
    }
    return static_cast<uint8_t>(value);
}

RootSource ReadRoot(std::wstring_view value) {
    const auto part = Split(value, L':');
    if (part.size() < 3 || part.size() > 4) {
        throw std::runtime_error("Expected --root KIND:SGPR:SLOT[:DWORD]");
    }
    RootKind kind;
    if (part[0] == L"constant" && part.size() == 4) {
        kind = RootKind::Constant;
    } else if (part[0] == L"table" && part.size() == 3) {
        kind = RootKind::Table;
    } else if (part[0] == L"srv" && part.size() == 3) {
        kind = RootKind::Srv;
    } else if (part[0] == L"uav" && part.size() == 3) {
        kind = RootKind::Uav;
    } else {
        throw std::runtime_error("Invalid root kind or DWORD argument");
    }
    return {kind, ByteValue(part[1]), ByteValue(part[2]), part.size() == 4 ? Number(part[3]) : 0};
}

struct Args {
    std::filesystem::path hlsl, compiled, pack, dxc;
    std::optional<Range> native;
    std::optional<size_t> packRecord;
    std::optional<Stage> packStage;
    bool packVerify = false;
    std::optional<Hash32> expectedSha;
    WaveOptions wave;
    bool threadsSet = false;
};

Stage ReadStageArg(std::wstring_view value) {
    if (value == L"ps" || value == L"0") {
        return Stage::Pixel;
    }
    if (value == L"vs" || value == L"1") {
        return Stage::Vertex;
    }
    if (value == L"cs" || value == L"5") {
        return Stage::Compute;
    }
    if (value == L"ms" || value == L"13") {
        return Stage::Mesh;
    }
    throw std::runtime_error("Expected stage ps|vs|cs|ms or 0|1|5|13");
}

Hash32 ReadHash(std::wstring_view value) {
    if (value.size() != 64) {
        throw std::runtime_error("Expected 64 hexadecimal SHA-256 digits");
    }
    Hash32 hash{};
    const auto digit = [](wchar_t c) -> unsigned {
        if (c >= L'0' && c <= L'9') {
            return static_cast<unsigned>(c - L'0');
        }
        if ((c | 32) >= L'a' && (c | 32) <= L'f') {
            return static_cast<unsigned>((c | 32) - L'a' + 10);
        }
        throw std::runtime_error("Invalid hexadecimal SHA-256 digit");
    };
    for (size_t j = 0; j < hash.size(); ++j) {
        hash[j] = static_cast<uint8_t>(16 * digit(value[2 * j]) + digit(value[2 * j + 1]));
    }
    return hash;
}

Args ParseArgs(std::span<wchar_t*> args) {
    Args out;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring_view flag = args[i];
        if (flag == L"--pack-verify") {
            out.packVerify = true;
            continue;
        }
        if (++i == args.size()) {
            throw std::runtime_error("Missing option value");
        }
        const std::wstring_view value = args[i];
        if (flag == L"-o") {
            out.hlsl = value;
        } else if (flag == L"--compile-dxil") {
            out.compiled = value;
        } else if (flag == L"--emit-pcshp") {
            out.pack = value;
        } else if (flag == L"--dxc") {
            out.dxc = value;
        } else if (flag == L"--native") {
            out.native = ReadRange(value);
        } else if (flag == L"--pack-record") {
            out.packRecord = Number(value);
        } else if (flag == L"--pack-stage") {
            out.packStage = ReadStageArg(value);
        } else if (flag == L"--expect-sha256") {
            out.expectedSha = ReadHash(value);
        } else if (flag == L"--root") {
            out.wave.roots.push_back(ReadRoot(value));
        } else if (flag == L"--threads" || flag == L"--local-id") {
            const auto fields = Split(value, L',');
            if (fields.size() != 3) {
                throw std::runtime_error("Expected three comma-separated values");
            }
            for (size_t j = 0; j < 3; ++j) {
                if (flag == L"--threads") {
                    out.wave.threads[j] = Number(fields[j]);
                } else if (fields[j] != L"-") {
                    out.wave.localIdVgprs[j] = ByteValue(fields[j]);
                }
            }
            out.threadsSet |= flag == L"--threads";
        } else {
            throw std::runtime_error("Unrecognized option");
        }
    }
    return out;
}

void PrintPackRecordDetails(PackReader& reader, size_t recordIndex) {
    const auto record = reader.Read(recordIndex);
    if (reader.Find(record.stage, record.sha) != &reader.Index()[recordIndex] ||
        (record.dxbc != Hash16{} && !reader.Find(record.stage, record.dxbc))) {
        throw std::runtime_error("PCSH lookup verification failed");
    }
    std::cout << "record " << recordIndex << " (stage " << static_cast<uint32_t>(record.stage)
        << " " << StageName(record.stage) << "): " << record.dxil.size()
        << " DXIL bytes, userDataDwords=" << record.userDataDwords
        << ", userData=" << record.userData.size()
        << ", samplers=" << record.samplers.size()
        << ", cbv/srv/uav=" << record.cbvs.size() << '/' << record.srvs.size() << '/' << record.uavs.size()
        << ", indexedViews=" << record.indexedViews.size()
        << ", features=0x" << std::hex << record.features << std::dec
        << "\nsha256 " << Hex(record.sha) << "\ndxbc " << Hex(record.dxbc) << '\n';
    const auto dxil = ParseContainer(record.dxil);
    std::cout << FormatStageMetadata(dxil);
    if (!dxil.resources.empty()) {
        std::cout << "DXIL PSV0 resources: " << dxil.resources.size() << '\n';
    }
}

void InspectPack(const std::filesystem::path& path, const Args& args) {
    PackReader reader(path);
    const auto& info = reader.Target();
    std::cout << "PCSHPK01 v1, " << reader.Index().size() << " records, max wave "
        << ((info.flags >> 8) & 255) << ", target flags " << info.flags
        << ", view heap limit " << info.viewHeapLimit << '\n';
    if (args.packRecord || args.packStage) {
        size_t recordIndex = 0;
        if (args.packRecord) {
            recordIndex = *args.packRecord;
        } else if (!reader.FindFirst(*args.packStage, &recordIndex)) {
            throw std::runtime_error("No records found for requested --pack-stage");
        }
        PrintPackRecordDetails(reader, recordIndex);
        return;
    }
    const auto summary = reader.Summarize(args.packVerify);
    for (const auto& s : summary.stages) {
        std::cout << "stage " << static_cast<uint32_t>(s.stage) << " (" << StageName(s.stage) << "): "
            << s.recordCount << " records, " << s.totalRecordBytes << " bytes"
            << ", rootDesc=" << s.rootDescriptorRecords
            << ", samplers=" << s.staticSamplerRecords
            << ", strides=" << s.strideFeatureRecords
            << ", verified=" << s.verifiedRecords << '\n';
    }
    std::cout << "summary verified: " << summary.verifiedSamples << " stage samples, "
        << summary.verifiedFullRecords << " full records\n";
    for (const auto& s : summary.stages) {
        if (s.firstRecordIndex) {
            PrintPackRecordDetails(reader, *s.firstRecordIndex);
        }
    }
}

Container LoadContainer(Bytes bytes, const Args& args) {
    auto container = ParseContainer(bytes);
    if (args.expectedSha && container.sha256 != *args.expectedSha) {
        throw std::runtime_error("SHA-256 does not match --expect-sha256");
    }
    return container;
}

Bytes Native(const Container& container, const Args& args) {
    if (!args.native) {
        throw std::runtime_error("Provide --native FOURCC:OFFSET:SIZE for the verified native code range");
    }
    return SelectNative(container, args.native->tag, args.native->offset, args.native->size);
}

void Inspect(const std::filesystem::path& path, const Args& args) {
    std::ifstream file(path, std::ios::binary);
    char magic[8]{};
    if (file.read(magic, sizeof(magic)) && std::string_view(magic, sizeof(magic)) == "PCSHPK01") {
        InspectPack(path, args);
        return;
    }
    const auto bytes = ReadBlob(path);
    const auto container = LoadContainer(bytes, args);
    constexpr std::array digestNames{"missing", "retail verified", "MD5 verified", "unrecognized"};
    std::cout << "DXBC " << StageName(container.stage) << ", " << bytes.size() << " bytes\nsha256 "
        << Hex(container.sha256) << "\ndxbc " << Hex(container.dxbcHash) << " ("
        << digestNames[static_cast<size_t>(container.digest)] << ")\n";
    if (container.threads) {
        const auto [x, y, z] = *container.threads;
        std::cout << "numthreads " << x << ' ' << y << ' ' << z << '\n';
    }
    std::cout << FormatStageMetadata(container);
    for (const auto& chunk : container.chunks) {
        std::cout << TagName(chunk.tag) << " +" << chunk.offset << ' ' << chunk.payload.size() << " bytes\n";
    }
    for (const auto& row : container.resources) {
        std::cout << "PSV0 type=" << row.type << " space=" << row.space << " registers=" << row.first
            << ".." << row.last;
        if (row.kind) {
            std::cout << " kind=" << *row.kind << " flags=" << *row.flags;
        }
        std::cout << '\n';
    }
    if (!container.nativeEnvelope.empty()) {
        std::cout << "XDAT envelope +" << container.nativeEnvelope.data() - bytes.data()
            << ' ' << container.nativeEnvelope.size() << " bytes\n";
    }
    const auto extracted = args.native ? std::vector<uint8_t>{} : ExtractNative(container);
    if (args.native || !extracted.empty()) {
        const auto native = args.native ? Native(container, args) : Bytes(extracted);
        const auto code = DecodeRdna2(native);
        std::cout << "GFX10.3: " << code.size() << " instructions, " << native.size() << " bytes\n";
        for (const auto& ins : code) {
            std::cout << Disassemble(ins) << '\n';
        }
    } else if (container.nativeMarker) {
        std::cout << "Scarlett markers found. Use --native with a verified chunk range.\n";
    }
}

void Translate(const std::filesystem::path& path, Args args) {
    if (args.hlsl.empty() || args.packRecord) {
        throw std::runtime_error("translate requires -o <new HLSL file>");
    }
    std::vector<std::filesystem::path> outputs{args.hlsl};
    for (const auto* output : {&args.compiled, &args.pack}) {
        if (!output->empty()) {
            outputs.push_back(*output);
        }
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto normalized = std::filesystem::absolute(outputs[i]).lexically_normal();
        if (std::filesystem::exists(outputs[i]) ||
            std::ranges::any_of(std::span(outputs).first(i), [&](const auto& earlier) {
                const auto previous = std::filesystem::absolute(earlier).lexically_normal();
                return CompareStringOrdinal(normalized.c_str(), -1, previous.c_str(), -1, TRUE) == CSTR_EQUAL;
            })) {
            throw std::runtime_error("Output paths must be distinct new files");
        }
    }
    const auto bytes = ReadBlob(path);
    const auto container = LoadContainer(bytes, args);
    if (container.digest == DigestStatus::Unrecognized && !args.expectedSha) {
        throw std::runtime_error("Unrecognized DXBC digest. Pin a trusted input with --expect-sha256.");
    }
    if (container.threads) {
        if (args.threadsSet && args.wave.threads != *container.threads) {
            throw std::runtime_error("--threads disagrees with PSV0");
        }
        args.wave.threads = *container.threads;
    }
    const auto code = DecodeRdna2(Native(container, args));
    auto translated = EmitWave32(container, code, BuildWaveIr(code), args.wave);
    if (!args.compiled.empty() || !args.pack.empty()) {
        const auto dxc = args.dxc.empty() ? FindDxc() : args.dxc;
        Scratch scratch;
        const auto temporaryHlsl = scratch.path / L"shader.hlsl";
        NewFile(temporaryHlsl, translated.hlsl);
        translated.record.dxil = CompileDxil(dxc, temporaryHlsl, scratch.path / L"shader.dxil");
        if (!args.pack.empty()) {
            const auto temporaryPack = scratch.path / L"shader.pcshp";
            WritePack(temporaryPack, {0x2002u, 999999, 0}, std::span(&translated.record, 1));
            NewFile(args.pack, ReadBlob(temporaryPack));
        }
        if (!args.compiled.empty()) {
            NewFile(args.compiled, translated.record.dxil);
        }
    }
    NewFile(args.hlsl, translated.hlsl);
    std::cout << "Translated " << code.size() << " instructions\n";
}

void EmitHeader(const std::filesystem::path& path, Args args) {
    if (args.hlsl.empty() || args.packRecord || args.packStage || args.packVerify) {
        throw std::runtime_error("emit-header requires -o <new HLSL file>");
    }
    std::vector<std::filesystem::path> outputs{args.hlsl};
    for (const auto* output : {&args.compiled, &args.pack}) {
        if (!output->empty()) {
            outputs.push_back(*output);
        }
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto normalized = std::filesystem::absolute(outputs[i]).lexically_normal();
        if (std::filesystem::exists(outputs[i]) ||
            std::ranges::any_of(std::span(outputs).first(i), [&](const auto& earlier) {
                const auto previous = std::filesystem::absolute(earlier).lexically_normal();
                return CompareStringOrdinal(normalized.c_str(), -1, previous.c_str(), -1, TRUE) == CSTR_EQUAL;
            })) {
            throw std::runtime_error("Output paths must be distinct new files");
        }
    }
    const auto bytes = ReadBlob(path);
    const auto container = LoadContainer(bytes, args);
    if (container.digest == DigestStatus::Unrecognized && !args.expectedSha) {
        throw std::runtime_error("Unrecognized DXBC digest. Pin a trusted input with --expect-sha256.");
    }
    auto emitted = EmitStageHeader(container, args.wave);
    if (!args.compiled.empty() || !args.pack.empty()) {
        const auto dxc = args.dxc.empty() ? FindDxc() : args.dxc;
        Scratch scratch;
        const auto temporaryHlsl = scratch.path / L"header.hlsl";
        NewFile(temporaryHlsl, emitted.hlsl);
        emitted.record.dxil = CompileDxil(dxc, temporaryHlsl, scratch.path / L"header.dxil", container.stage);
        if (!args.pack.empty()) {
            const auto temporaryPack = scratch.path / L"header.pcshp";
            WritePack(temporaryPack, {0x2002u, 999999, 0}, std::span(&emitted.record, 1));
            NewFile(args.pack, ReadBlob(temporaryPack));
        }
        if (!args.compiled.empty()) {
            NewFile(args.compiled, emitted.record.dxil);
        }
    }
    NewFile(args.hlsl, emitted.hlsl);
    std::cout << "Emitted " << StageName(container.stage) << " stage header\n";
}
}

std::vector<uint8_t> ReadBlob(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || file.tellg() < 0 || static_cast<uint64_t>(file.tellg()) > 128ull * 1024 * 1024) {
        throw std::runtime_error("Cannot open input or input exceeds 128 MiB");
    }
    std::vector<uint8_t> result(static_cast<size_t>(file.tellg()));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(result.data()), static_cast<std::streamsize>(result.size()))) {
        throw std::runtime_error("Cannot read input");
    }
    return result;
}

void NewFile(const std::filesystem::path& path, Bytes bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Cannot create output, Win32 error " + std::to_string(GetLastError()));
    }
    DWORD written = 0;
    const bool ok = bytes.size() <= MAXDWORD &&
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size();
    const BOOL close = CloseHandle(file);
    if (!ok || !close) {
        DeleteFileW(path.c_str());
        throw std::runtime_error("Cannot write output");
    }
}

void NewFile(const std::filesystem::path& path, std::string_view content) {
    NewFile(path, Bytes(reinterpret_cast<const uint8_t*>(content.data()), content.size()));
}

Scratch::Scratch() {
    const auto base = std::filesystem::temp_directory_path();
    std::random_device random;
    for (int attempt = 0; attempt < 16; ++attempt) {
        auto candidate = base / ("scarlett_l8_" + std::to_string(random()) + "_" + std::to_string(random()));
        if (std::filesystem::create_directory(candidate)) {
            path = std::move(candidate);
            return;
        }
    }
    throw std::runtime_error("Cannot create private temporary directory");
}

Scratch::~Scratch() {
    std::error_code ignored;
    std::filesystem::directory_iterator it(path, ignored);
    const std::filesystem::directory_iterator end;
    while (!ignored && it != end) {
        std::error_code removeError;
        std::filesystem::remove(it->path(), removeError);
        it.increment(ignored);
    }
    std::filesystem::remove(path, ignored);
}

std::filesystem::path FindDxc() {
    wchar_t resolved[32768]{};
    const DWORD size = SearchPathW(nullptr, L"dxc.exe", nullptr, static_cast<DWORD>(std::size(resolved)),
        resolved, nullptr);
    if (size > 0 && size < std::size(resolved)) {
        return resolved;
    }
    const auto length = GetEnvironmentVariableW(L"ProgramFiles(x86)", resolved, static_cast<DWORD>(std::size(resolved)));
    if (length == 0 || length >= std::size(resolved)) {
        return {};
    }
    const auto sdk = std::filesystem::path(resolved) / L"Windows Kits" / L"10" / L"bin";
    std::filesystem::path newest;
    std::array<uint32_t, 4> best{};
    std::error_code ignored;
    for (const auto& entry : std::filesystem::directory_iterator(sdk, ignored)) {
        const auto filename = entry.path().filename().wstring();
        const auto segments = Split(filename, L'.');
        if (segments.size() != 4 || !std::ranges::all_of(segments, [](std::wstring_view item) {
            return !item.empty() && std::ranges::all_of(item, [](wchar_t c) { return c >= L'0' && c <= L'9'; });
        })) {
            continue;
        }
        const std::array version{Number(segments[0]), Number(segments[1]), Number(segments[2]), Number(segments[3])};
        const auto candidate = entry.path() / L"x64" / L"dxc.exe";
        if (version > best && std::filesystem::is_regular_file(candidate)) {
            newest = candidate;
            best = version;
        }
    }
    return newest;
}

std::vector<uint8_t> CompileDxil(const std::filesystem::path& dxc, const std::filesystem::path& hlsl,
    const std::filesystem::path& dxil, Stage stage) {
    if (dxc.empty()) {
        throw std::runtime_error("DXC is required for Shader Model 6.6 WaveSize");
    }
    const wchar_t* profile = nullptr;
    switch (stage) {
    case Stage::Compute: profile = L"cs_6_6"; break;
    case Stage::Vertex:  profile = L"vs_6_6"; break;
    case Stage::Mesh:    profile = L"ms_6_6"; break;
    case Stage::Pixel:   profile = L"ps_6_6"; break;
    default: throw std::runtime_error("Unsupported DXC SM 6.6 target stage");
    }
    const auto input = L"\"" + hlsl.wstring() + L"\"";
    const auto output = L"\"" + dxil.wstring() + L"\"";
    const wchar_t* argv[]{L"dxc", L"-T", profile, L"-E", L"main", L"-WX",
        L"-Gis", L"-Fo", output.c_str(), input.c_str(), nullptr};
    if (_wspawnv(_P_WAIT, dxc.c_str(), argv) != 0) {
        throw std::runtime_error("DXC failed to compile or validate SM 6.6 HLSL");
    }
    auto bytes = ReadBlob(dxil);
    const auto parsed = ParseContainer(bytes);
    if (parsed.digest != DigestStatus::Retail || parsed.stage != stage || parsed.desktopBitcode.empty()) {
        throw std::runtime_error("DXC output lacks a verified desktop container for requested stage");
    }
    return bytes;
}
}

int wmain(int argc, wchar_t** argv) {
    using namespace scarlett;
    try {
        const std::wstring_view mode = argc > 1 ? argv[1] : L"";
        if (mode == L"self-test" && argc == 2) {
            SelfTest();
            return 0;
        }
        if ((mode == L"inspect" || mode == L"translate") && argc >= 3) {
            auto args = ParseArgs(std::span(argv + 3, static_cast<size_t>(argc - 3)));
            if (mode == L"inspect") {
                Inspect(argv[2], args);
            } else {
                Translate(argv[2], std::move(args));
            }
            return 0;
        }
        if (mode == L"emit-header" && argc >= 3) {
            auto args = ParseArgs(std::span(argv + 3, static_cast<size_t>(argc - 3)));
            EmitHeader(argv[2], std::move(args));
            return 0;
        }
        std::cerr << "Usage:\n"
            "  inspect FILE [--native FOURCC:OFFSET:SIZE] [--pack-record N] [--pack-stage ps|vs|cs|ms]\n"
            "    [--pack-verify] [--expect-sha256 HEX]\n"
            "  translate FILE -o NEW.hlsl --native FOURCC:OFFSET:SIZE [--threads X,Y,Z]\n"
            "    [--local-id VX,VY,VZ] [--root KIND:SGPR:SLOT[:DWORD]] [--expect-sha256 HEX]\n"
            "    [--compile-dxil NEW.dxil] [--emit-pcshp NEW.pcshp] [--dxc PATH]\n"
            "  emit-header FILE -o NEW.hlsl [--threads X,Y,Z] [--root KIND:SGPR:SLOT[:DWORD]]\n"
            "    [--expect-sha256 HEX] [--compile-dxil NEW.dxil] [--emit-pcshp NEW.pcshp] [--dxc PATH]\n"
            "  self-test\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
