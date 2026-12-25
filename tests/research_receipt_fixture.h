#pragma once
#include "agent/sha256.h"
#include "plugins/research/research_service.h"
#include <fstream>
#include <nlohmann/json.hpp>

namespace research_fixture {
// Simulate a validly checksummed file from a different run or schema.
inline void replace_payload(const std::filesystem::path& path, const nlohmann::json& changes) {
    auto envelope = nlohmann::json::parse(std::ifstream(path));
    envelope.at("payload").update(changes);
    envelope.at("checksum") = agent::sha256_hex(envelope.at("payload").dump());
    std::ofstream(path) << envelope.dump();
}
inline bool replace_report(const std::filesystem::path& root,
                           agent::plugins::research::EvidenceRecord record,
                           const nlohmann::json& report) {
    namespace r = agent::plugins::research;
    const auto dir = root / record.research_id;
    record.excerpt = report.dump();
    record.content_sha256 = agent::sha256_hex(record.excerpt);
    std::filesystem::remove(dir / (record.id + ".json"));
    if (!r::EvidenceLedger(root).put(record).ok())
        return false;
    replace_payload(dir / "attempts" / (record.id + ".result.json"),
                    {{"summary", r::evidence_digest(record)}});
    return true;
}
} // namespace research_fixture
