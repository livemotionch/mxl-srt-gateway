#include "mxl/domain.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

// Reads consecutive grains of a video flow from its head and prints one line per grain:
// "<index> <fnv1a-64 of the payload> <valid|invalid|missing>". Two flows of the same source
// (e.g. GPU_FLOWS=auto and off) give the same hashes for the same pictures.
// Usage: mxl-srt-grain-hash <domain-dir> <flow-id> <grains>
int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::cerr << "usage: mxl-srt-grain-hash <domain-dir> <flow-id> <grains>\n";
        return 2;
    }
    using namespace srtgw;
    try
    {
        MxlDomain domain(argv[1], "hash", 1000000000, false);
        MxlVideoReader reader;
        if (!reader.open(domain, argv[2]))
        {
            std::cerr << "flow not found\n";
            return 1;
        }
        int const want = std::atoi(argv[3]);
        std::uint64_t index = reader.head();
        std::vector<std::uint8_t> payload;
        for (int i = 0; i < want; ++i, ++index)
        {
            bool invalid = false;
            if (!reader.read(index, 500000000, payload, &invalid))
            {
                std::cout << index << " 0 missing\n";
                continue;
            }
            std::uint64_t hash = 1469598103934665603ULL;
            for (auto const byte : payload)
            {
                hash = (hash ^ byte) * 1099511628211ULL;
            }
            std::cout << index << " " << std::hex << hash << std::dec << " " << (invalid ? "invalid" : "valid") << "\n";
        }
    }
    catch (std::exception const& ex)
    {
        std::cerr << ex.what() << "\n";
        return 1;
    }
    return 0;
}
