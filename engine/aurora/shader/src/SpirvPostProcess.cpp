//
// Deterministic SPIR-V artifact finalization (strip OpSource, extract native entry).
//

#include "SpirvArtifact.h"

#include <cstring>

namespace sky::aurora {

    namespace {
        bool Fail(std::string &error, const std::string &message)
        {
            error = message;
            return false;
        }
    } // namespace

    bool FinalizeSpirvArtifact(std::vector<uint8_t> &code, ShaderStageFlagBit stage, std::string &entry, std::string &error)
    {
        error.clear();
        if (code.size() < 20 || code.size() % 4)
            return Fail(error, "Malformed SPIR-V payload");
        const auto word = [&](size_t index) {
            const auto *bytes = code.data() + index * 4;
            return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
        };
        if (word(0) != 0x07230203u || word(4) != 0)
            return Fail(error, "Malformed SPIR-V header");
        uint32_t model = 0;
        switch (stage) {
        case ShaderStageFlagBit::VS: model = 0; break;
        case ShaderStageFlagBit::FS: model = 4; break;
        case ShaderStageFlagBit::CS: model = 5; break;
        case ShaderStageFlagBit::TAS: model = 5364; break;
        case ShaderStageFlagBit::MS: model = 5365; break;
        default: return Fail(error, "Unsupported SPIR-V entry stage");
        }
        std::vector<uint8_t> finalized;
        finalized.reserve(code.size());
        finalized.insert(finalized.end(), code.begin(), code.begin() + 20);
        std::string nativeEntry;
        for (size_t i = 5; i < code.size() / 4;) {
            const auto instruction = word(i);
            const auto count       = instruction >> 16;
            const auto opcode      = instruction & 0xffffu;
            if (!count || count > code.size() / 4 - i)
                return Fail(error, "Malformed SPIR-V instruction");
            const auto terminated = [&](size_t first) { return std::memchr(code.data() + (i + first) * 4, 0, (count - first) * 4) != nullptr; };
            if (opcode == 3) {
                if (count < 3 || (count > 4 && !terminated(4)))
                    return Fail(error, "Malformed SPIR-V OpSource");
            } else if (opcode == 2) {
                if (count < 2 || !terminated(1))
                    return Fail(error, "Malformed SPIR-V OpSourceContinued");
            } else {
                if (opcode == 15) {
                    if (count < 4)
                        return Fail(error, "Malformed SPIR-V entry point");
                    const char *name = reinterpret_cast<const char *>(code.data() + (i + 3) * 4);
                    const char *end  = static_cast<const char *>(std::memchr(name, 0, (count - 3) * 4));
                    if (!end || end == name)
                        return Fail(error, "Malformed SPIR-V entry point");
                    if (word(i + 1) == model) {
                        if (!nativeEntry.empty())
                            return Fail(error, "Ambiguous SPIR-V entry point");
                        nativeEntry.assign(name, end);
                    }
                }
                finalized.insert(finalized.end(), code.begin() + i * 4, code.begin() + (i + count) * 4);
            }
            i += count;
        }
        if (nativeEntry.empty())
            return Fail(error, "SPIR-V has no matching native entry point");
        code  = std::move(finalized);
        entry = std::move(nativeEntry);
        return true;
    }

} // namespace sky::aurora
