#include "pcshp_writer.h"

#include <algorithm>
#include <numeric>
#include <stdexcept>
#include <tuple>

namespace scarlett {
namespace {
constexpr size_t kHeader = 48, kIndex = 68, kRecord = 108, kMaxRecord = 8 * 1024 * 1024;
constexpr uint32_t kMaxEntries = 250000;

template<size_t Size>
std::array<uint8_t, Size> ReadArray(Bytes data, size_t offset) {
    if (offset > data.size() || Size > data.size() - offset) {
        throw std::runtime_error("Truncated PCSH hash");
    }
    std::array<uint8_t, Size> result{};
    std::ranges::copy(data.subspan(offset, Size), result.begin());
    return result;
}

std::vector<uint8_t> ReadAt(std::ifstream& file, uint64_t offset, size_t count) {
    std::vector<uint8_t> bytes(count);
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(count))) {
        throw std::runtime_error("Truncated PCSH file");
    }
    return bytes;
}

void Write(std::ofstream& file, Bytes bytes) {
    if (!file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("PCSH write failed");
    }
}

void WriteTarget(std::vector<uint8_t>& bytes, PackTarget target) {
    Put32(bytes, target.flags);
    Put32(bytes, target.viewHeapLimit);
    Put32(bytes, target.rawViewsBase);
}

PackTarget ReadTarget(Bytes bytes, size_t offset) {
    return {U32(bytes, offset), U32(bytes, offset + 4), U32(bytes, offset + 8)};
}

bool StageSupported(Stage stage) {
    return stage == Stage::Pixel || stage == Stage::Vertex || stage == Stage::Compute || stage == Stage::Mesh;
}

void ValidateRecord(const PackRecord& record, bool verifyDigests = true) {
    if (!StageSupported(record.stage) || record.userDataDwords > 64 ||
        record.userData.size() > 256 || record.samplers.size() > 128 ||
        record.cbvs.size() > 64 || record.srvs.size() > 64 || record.uavs.size() > 64 ||
        record.indexedViews.size() > 128 || record.dxil.size() > kMaxRecord) {
        throw std::runtime_error("PCSH record exceeds v1 limits");
    }
    for (const auto& entry : record.userData) {
        if (entry.index >= record.userDataDwords) {
            throw std::runtime_error("PCSH user data index out of bounds");
        }
    }
    const auto dxil = ParseContainer(record.dxil, {verifyDigests});
    if (dxil.stage != record.stage || dxil.desktopBitcode.empty()) {
        throw std::runtime_error("PCSH DXIL stage or bitcode mismatch");
    }
}

std::vector<uint8_t> Encode(const PackRecord& record, PackTarget target) {
    ValidateRecord(record);
    std::vector<uint8_t> bytes;
    Put32(bytes, Tag("PCSH"));
    Put32(bytes, 1);
    Put32(bytes, static_cast<uint32_t>(record.stage));
    WriteTarget(bytes, target);
    Put32(bytes, record.userDataDwords);
    for (const size_t count : {record.userData.size(), record.samplers.size(), record.cbvs.size(),
        record.srvs.size(), record.uavs.size(), record.indexedViews.size(), record.dxil.size()}) {
        Put32(bytes, static_cast<uint32_t>(count));
    }
    bytes.insert(bytes.end(), record.sha.begin(), record.sha.end());
    bytes.insert(bytes.end(), record.dxbc.begin(), record.dxbc.end());
    Put32(bytes, record.features);
    for (const auto& entry : record.userData) {
        Put32(bytes, entry.index);
        Put32(bytes, uint32_t{entry.slot} | (uint32_t{entry.rootKind} << 8));
        Put32(bytes, entry.otherCode);
        Put32(bytes, entry.dword);
    }
    for (const auto& sampler : record.samplers) {
        for (const uint32_t word : sampler) {
            Put32(bytes, word);
        }
    }
    for (const auto* slots : {&record.cbvs, &record.srvs, &record.uavs}) {
        bytes.insert(bytes.end(), slots->begin(), slots->end());
    }
    bytes.resize((bytes.size() + 3) & ~size_t{3});
    for (const auto& view : record.indexedViews) {
        for (const uint32_t word : view) {
            Put32(bytes, word);
        }
    }
    bytes.insert(bytes.end(), record.dxil.begin(), record.dxil.end());
    if (bytes.size() > kMaxRecord) {
        throw std::runtime_error("PCSH record exceeds 8 MiB");
    }
    return bytes;
}
}

PackReader::PackReader(const std::filesystem::path& path) : file_(path, std::ios::binary | std::ios::ate) {
    if (!file_ || file_.tellg() < static_cast<std::streamoff>(kHeader)) {
        throw std::runtime_error("Missing PCSH pack header");
    }
    const auto fileSize = static_cast<uint64_t>(file_.tellg());
    const auto header = ReadAt(file_, 0, kHeader);
    if (U32(header, 0) != Tag("PCSH") || U32(header, 4) != Tag("PK01") || U32(header, 8) != 1) {
        throw std::runtime_error("Expected PCSHPK01 version 1");
    }
    const uint32_t count = U32(header, 12);
    target_ = ReadTarget(header, 16);
    const uint64_t indexOffset = U64(header, 32), payloadOffset = U64(header, 40);
    const size_t size = size_t{count} * kIndex;
    if (count == 0 || count > kMaxEntries || indexOffset < kHeader || indexOffset > payloadOffset ||
        payloadOffset > fileSize || size > payloadOffset - indexOffset) {
        throw std::runtime_error("Invalid PCSH index boundaries");
    }
    const auto index = ReadAt(file_, indexOffset, size);
    for (size_t i = 0; i < count; ++i) {
        const auto row = Bytes(index).subspan(i * kIndex, kIndex);
        const PackIndex entry{static_cast<Stage>(U32(row, 48)), U32(row, 52),
            ReadArray<32>(row, 0), ReadArray<16>(row, 32), U64(row, 56), U32(row, 64)};
        if (!StageSupported(entry.stage) || entry.offset < payloadOffset || entry.offset > fileSize ||
            entry.size < kRecord || entry.size > kMaxRecord || entry.size > fileSize - entry.offset ||
            (!index_.empty() && std::tie(index_.back().stage, index_.back().sha) >= std::tie(entry.stage, entry.sha))) {
            throw std::runtime_error("Invalid or unsorted PCSH index entry");
        }
        index_.push_back(entry);
    }
    byDxbc_.resize(index_.size());
    std::iota(byDxbc_.begin(), byDxbc_.end(), size_t{0});
    std::ranges::sort(byDxbc_, {}, [&](size_t indexPosition) {
        const auto& entry = index_[indexPosition];
        return std::tie(entry.stage, entry.dxbc);
    });
}

const PackIndex* PackReader::Find(Stage stage, const Hash32& sha) const {
    const auto key = std::tie(stage, sha);
    const auto it = std::ranges::lower_bound(index_, key, {}, [](const PackIndex& entry) {
        return std::tie(entry.stage, entry.sha);
    });
    return it != index_.end() && std::tie(it->stage, it->sha) == key ? &*it : nullptr;
}

const PackIndex* PackReader::Find(Stage stage, const Hash16& dxbc) const {
    if (dxbc == Hash16{}) {
        return nullptr;
    }
    const auto key = std::tie(stage, dxbc);
    const auto it = std::ranges::lower_bound(byDxbc_, key, {}, [&](size_t indexPosition) {
        return std::tie(index_[indexPosition].stage, index_[indexPosition].dxbc);
    });
    if (it == byDxbc_.end()) {
        return nullptr;
    }
    const auto& entry = index_[*it];
    return std::tie(entry.stage, entry.dxbc) == key ? &entry : nullptr;
}

const PackIndex* PackReader::FindFirst(Stage stage, size_t* outIndex) const {
    const auto it = std::ranges::lower_bound(index_, stage, {}, &PackIndex::stage);
    if (it == index_.end() || it->stage != stage) {
        return nullptr;
    }
    if (outIndex) {
        *outIndex = static_cast<size_t>(it - index_.begin());
    }
    return &*it;
}

PackRecord PackReader::Read(size_t recordIndex, bool verifyDigests) {
    const auto& item = index_.at(recordIndex);
    const auto storage = ReadAt(file_, item.offset, item.size);
    const Bytes bytes(storage);
    if (U32(bytes, 0) != Tag("PCSH") || U32(bytes, 4) != 1 ||
        U32(bytes, 8) != static_cast<uint32_t>(item.stage) || ReadTarget(bytes, 12) != target_ ||
        ReadArray<32>(bytes, 56) != item.sha || ReadArray<16>(bytes, 88) != item.dxbc ||
        U32(bytes, 104) != item.features) {
        throw std::runtime_error("PCSH record disagrees with its index");
    }
    PackRecord record;
    record.stage = item.stage;
    record.features = item.features;
    record.sha = item.sha;
    record.dxbc = item.dxbc;
    record.userDataDwords = U32(bytes, 24);
    const size_t users = U32(bytes, 28), samplers = U32(bytes, 32), cbvs = U32(bytes, 36),
        srvs = U32(bytes, 40), uavs = U32(bytes, 44), views = U32(bytes, 48), dxil = U32(bytes, 52);
    const size_t slots = cbvs + srvs + uavs;
    const size_t expected = kRecord + 16 * users + 40 * samplers + ((slots + 3) & ~size_t{3}) + 12 * views + dxil;
    if (expected != bytes.size() || users > 256 || samplers > 128 ||
        cbvs > 64 || srvs > 64 || uavs > 64 || views > 128) {
        throw std::runtime_error("Invalid PCSH record dimensions");
    }
    size_t offset = kRecord;
    for (size_t i = 0; i < users; ++i, offset += 16) {
        record.userData.push_back({U32(bytes, offset), bytes[offset + 4], bytes[offset + 5],
            U32(bytes, offset + 8), U32(bytes, offset + 12)});
    }
    for (size_t i = 0; i < samplers; ++i) {
        auto& sampler = record.samplers.emplace_back();
        for (auto& word : sampler) {
            word = U32(bytes, offset);
            offset += 4;
        }
    }
    const auto readSlots = [&](size_t count, std::vector<uint8_t>& out) {
        const auto source = bytes.subspan(offset, count);
        out.assign(source.begin(), source.end());
        offset += count;
    };
    readSlots(cbvs, record.cbvs);
    readSlots(srvs, record.srvs);
    readSlots(uavs, record.uavs);
    offset = (offset + 3) & ~size_t{3};
    for (size_t i = 0; i < views; ++i, offset += 12) {
        record.indexedViews.push_back({U32(bytes, offset), U32(bytes, offset + 4), U32(bytes, offset + 8)});
    }
    const auto code = bytes.subspan(offset);
    record.dxil.assign(code.begin(), code.end());
    ValidateRecord(record, verifyDigests);
    return record;
}

PackSummary PackReader::Summarize(bool verifyAllRecords) {
    PackSummary summary;
    summary.target = target_;
    summary.totalRecords = index_.size();

    const auto slotForStage = [&](Stage stage) -> PackStageSummary* {
        for (auto& s : summary.stages) {
            if (s.stage == stage) {
                return &s;
            }
        }
        return nullptr;
    };

    for (size_t i = 0; i < index_.size(); ++i) {
        const auto& entry = index_[i];
        if (Find(entry.stage, entry.sha) != &entry) {
            throw std::runtime_error("PCSH SHA-256 index lookup verification failed");
        }
        if (entry.dxbc != Hash16{} && !Find(entry.stage, entry.dxbc)) {
            throw std::runtime_error("PCSH DXBC index lookup verification failed");
        }
        summary.totalRecordBytes += entry.size;
        PackStageSummary* stageSummary = slotForStage(entry.stage);
        if (stageSummary == nullptr) {
            throw std::runtime_error("Unsupported stage in PCSH summary");
        }
        if (!stageSummary->firstRecordIndex) {
            stageSummary->firstRecordIndex = i;
        }
        stageSummary->recordCount++;
        stageSummary->totalRecordBytes += entry.size;
        if ((entry.features & (1u << 7)) != 0u) {
            stageSummary->rootDescriptorRecords++;
        }
        if ((entry.features & (1u << 6)) != 0u) {
            stageSummary->staticSamplerRecords++;
        }
        if ((entry.features & 3u) != 0u) {
            stageSummary->strideFeatureRecords++;
        }
        if (verifyAllRecords) {
            const auto record = Read(i, false);
            stageSummary->totalDxilBytes += record.dxil.size();
            stageSummary->verifiedRecords++;
            summary.verifiedFullRecords++;
        }
    }

    for (auto& stageSummary : summary.stages) {
        if (!stageSummary.firstRecordIndex) {
            continue;
        }
        const auto record = Read(*stageSummary.firstRecordIndex, true);
        if (!verifyAllRecords) {
            stageSummary.totalDxilBytes += record.dxil.size();
            stageSummary.verifiedRecords++;
        }
        summary.verifiedSamples++;
    }
    return summary;
}

void WritePack(const std::filesystem::path& path, PackTarget target, std::span<const PackRecord> records) {
    if (records.empty() || records.size() > kMaxEntries) {
        throw std::runtime_error("Invalid PCSH record count");
    }
    std::vector<const PackRecord*> order;
    for (const auto& record : records) {
        order.push_back(&record);
    }
    const auto key = [](const PackRecord* record) { return std::tie(record->stage, record->sha); };
    std::ranges::sort(order, {}, key);
    const uint64_t payloadOffset = kHeader + kIndex * records.size();
    uint64_t offset = payloadOffset;
    std::vector<uint8_t> index;
    std::vector<std::vector<uint8_t>> encoded;
    const PackRecord* previous = nullptr;
    for (const auto* record : order) {
        if (previous != nullptr && key(previous) == key(record)) {
            throw std::runtime_error("Duplicate stage and SHA-256 in PCSH pack");
        }
        auto& bytes = encoded.emplace_back(Encode(*record, target));
        index.insert(index.end(), record->sha.begin(), record->sha.end());
        index.insert(index.end(), record->dxbc.begin(), record->dxbc.end());
        Put32(index, static_cast<uint32_t>(record->stage));
        Put32(index, record->features);
        Put64(index, offset);
        Put32(index, static_cast<uint32_t>(bytes.size()));
        offset += bytes.size();
        previous = record;
    }
    std::vector<uint8_t> header;
    Put32(header, Tag("PCSH"));
    Put32(header, Tag("PK01"));
    Put32(header, 1);
    Put32(header, static_cast<uint32_t>(records.size()));
    WriteTarget(header, target);
    Put32(header, 0);
    Put64(header, kHeader);
    Put64(header, payloadOffset);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Write(file, header);
    Write(file, index);
    for (const auto& bytes : encoded) {
        Write(file, bytes);
    }
    file.close();
    if (!file) {
        throw std::runtime_error("PCSH file could not be finalized");
    }
}

}
