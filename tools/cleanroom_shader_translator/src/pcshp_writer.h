#pragma once

#include "dxbc_scarlett_container.h"

#include <filesystem>
#include <fstream>

namespace scarlett {

struct PackTarget {
    uint32_t flags = 32u << 8;
    uint32_t viewHeapLimit = 999999;
    uint32_t rawViewsBase = 0;
    bool operator==(const PackTarget&) const = default;
};
struct UserData {
    uint32_t index;
    uint8_t slot, rootKind;
    uint32_t otherCode, dword;
    bool operator==(const UserData&) const = default;
};
struct PackRecord {
    Stage stage = Stage::Unknown;
    uint32_t features = 0, userDataDwords = 0;
    Hash32 sha{};
    Hash16 dxbc{};
    std::vector<UserData> userData;
    std::vector<std::array<uint32_t, 10>> samplers;
    std::vector<uint8_t> cbvs, srvs, uavs;
    std::vector<std::array<uint32_t, 3>> indexedViews;
    std::vector<uint8_t> dxil;
};
struct PackIndex {
    Stage stage;
    uint32_t features;
    Hash32 sha;
    Hash16 dxbc;
    uint64_t offset;
    uint32_t size;
};

struct PackStageSummary {
    Stage stage = Stage::Unknown;
    uint64_t recordCount = 0;
    uint64_t totalRecordBytes = 0;
    uint64_t totalDxilBytes = 0;
    uint64_t verifiedRecords = 0;
    uint64_t rootDescriptorRecords = 0;
    uint64_t staticSamplerRecords = 0;
    uint64_t strideFeatureRecords = 0;
    std::optional<size_t> firstRecordIndex;
};

struct PackSummary {
    PackTarget target{};
    uint64_t totalRecords = 0;
    uint64_t totalRecordBytes = 0;
    std::array<PackStageSummary, 4> stages{{
        PackStageSummary{Stage::Pixel},
        PackStageSummary{Stage::Vertex},
        PackStageSummary{Stage::Compute},
        PackStageSummary{Stage::Mesh},
    }};
    uint64_t verifiedSamples = 0;
    uint64_t verifiedFullRecords = 0;
};

class PackReader {
public:
    explicit PackReader(const std::filesystem::path& path);
    const PackTarget& Target() const { return target_; }
    std::span<const PackIndex> Index() const { return index_; }
    const PackIndex* Find(Stage stage, const Hash32& sha) const;
    const PackIndex* Find(Stage stage, const Hash16& dxbc) const;
    const PackIndex* FindFirst(Stage stage, size_t* outIndex = nullptr) const;
    PackRecord Read(size_t recordIndex, bool verifyDigests = true);
    PackSummary Summarize(bool verifyAllRecords = false);
private:
    std::ifstream file_;
    PackTarget target_;
    std::vector<PackIndex> index_;
    std::vector<size_t> byDxbc_;
};

void WritePack(const std::filesystem::path& path, PackTarget target, std::span<const PackRecord> records);

}
