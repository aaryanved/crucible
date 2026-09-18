#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace crucible::synth {

const std::vector<std::string>& categories();
// Returns a finished scenario pack (FlatBuffers bytes).
std::vector<uint8_t> generate(const std::string& category, uint64_t seed, std::string* id_out = nullptr);

}  // namespace crucible::synth
